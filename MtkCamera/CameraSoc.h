/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_SOC_H
#define MTK_CAMERA_SOC_H

#include <stdint.h>

/* MT6789 (isp6s) raw capture path without the vendor HAL:
 *   sensor -> CSI D-PHY port -> SENINFn -> SENINF mux n -> camera mux 5/7
 *   -> CAMSV2/4 -> IMGO DMA into a physically contiguous buffer below 4 GiB,
 *   larb13 port in physical bypass.
 *
 * Portable core: every register access goes through MTK_CAM_SOC_IO, so the
 * same sequence runs in the driver and against the emulated register model
 * in the host test. The core keeps no OS objects and never sleeps except
 * through DelayUs. The caller serialises calls; MtkCamSocInterrupt may run
 * concurrently with them. Stop fences it through Io.Fence before the CAMSV
 * clocks or the power domain can go away.
 *
 * Shared SoC pages (SPM, INFRACFG_AO, TOPCKGEN) are reached through the
 * SPM0 camera lease (LeaseRead/LeaseWrite); camera blocks through the hub's
 * own mappings (Read/Write). */

typedef enum {
    MtkCamLeaseSpm = 0,      /* 0x10006000 */
    MtkCamLeaseInfra = 1,    /* 0x10001000 */
    MtkCamLeaseTopckgen = 2  /* 0x10000000 */
} MTK_CAM_LEASE_REGION;

typedef enum {
    MtkCamCamsys = 0,     /* 0x1A000000, 4 KiB: CAMSYS_MAIN clock gates */
    MtkCamLarb = 1,       /* 0x1A001000, 4 KiB: SMI larb13 */
    MtkCamSeninf = 2,     /* 0x1A004000, 24 KiB: SENINF top, SENINF1..6, muxes */
    MtkCamSubCommon = 3,  /* 0x1A00D000, 4 KiB: cam SMI sub-common 0 */
    MtkCamPhy = 4,        /* 0x11C80000, 48 KiB: CSI0..2 analog PHY */
    MtkCamCamsv = 5,      /* selected CAMSV register window */
    MtkCamRegions = 6
} MTK_CAM_REGION;

static const uint64_t MtkCamRegionBase[MtkCamRegions] = {
    0x1A000000u, 0x1A001000u, 0x1A004000u, 0x1A00D000u, 0x11C80000u, 0x1A092000u
};
static const uint32_t MtkCamRegionLength[MtkCamRegions] = {
    0x1000u, 0x1000u, 0x6000u, 0x1000u, 0xC000u, 0x3000u
};

typedef enum { MtkCamsv2 = 0, MtkCamsv4, MtkCamsvCount } MTK_CAMSV;

typedef struct {
    uint32_t Base, Length, Gsiv, Mux, LarbPort;
    uint32_t ImgoCon[3];
} MTK_CAMSV_CONFIG;

extern const MTK_CAMSV_CONFIG MtkCamsvConfig[MtkCamsvCount];

/* Read/Write return 0 on success. A read returning all ones is treated as a
 * bus error by the core where the value feeds a decision.
 * Fence (optional) returns once no MtkCamSocInterrupt call is still running
 * on another processor: the driver synchronises with its connected interrupt.
 * NULL when no interrupt can call MtkCamSocInterrupt. */
typedef struct {
    void *Context;
    int (*Read)(void *Context, unsigned Region, unsigned Offset, uint32_t *Value);
    int (*Write)(void *Context, unsigned Region, unsigned Offset, uint32_t Value);
    int (*LeaseRead)(void *Context, unsigned Region, unsigned Offset, uint32_t *Value);
    int (*LeaseWrite)(void *Context, unsigned Region, unsigned Offset, uint32_t Value);
    void (*DelayUs)(void *Context, unsigned Microseconds);
    void (*Fence)(void *Context);
    MTK_CAMSV Camsv;
} MTK_CAM_SOC_IO;

typedef enum {
    MtkCamOk = 0,
    MtkCamInvalid,      /* bad argument or call in the wrong state */
    MtkCamIoError,      /* access failed, read back a different value or all ones */
    MtkCamTimeout,      /* a status bit did not reach its value */
    MtkCamNoDisplay,    /* the DISP (MM) domain is off: SMI common is unpowered */
    MtkCamNoSignal,     /* no CSI-2 packets on the selected port */
    MtkCamNoFrame       /* packets arrive but CAMSV saw no frame */
} MTK_CAM_STATUS;

/* Stage of the last started step; recorded with failures. */
typedef enum {
    MtkCamStageNone = 0,
    MtkCamStageSpmKey, MtkCamStageDisplayDomain, MtkCamStageCamClock,
    MtkCamStageCamOn, MtkCamStageCamOn2nd, MtkCamStageCamIsolation,
    MtkCamStageLarbClock, MtkCamStageSram, MtkCamStageBusProtect,
    MtkCamStageCamsysClocks, MtkCamStageSeninfClock, MtkCamStageSmi,
    MtkCamStageMclk, MtkCamStageCsiReset, MtkCamStagePhy, MtkCamStageCsi,
    MtkCamStageSeninfMux, MtkCamStageCamMux, MtkCamStageSignal,
    MtkCamStageCamsvReset, MtkCamStageCamsv, MtkCamStageFrame,
    MtkCamStageStop, MtkCamStagePowerOff, MtkCamStageCamsvPrime
} MTK_CAM_STAGE;

/* CSI port 0..2 with 1, 2 or 4 data lanes. The port always runs as one
 * 4-lane D-PHY port (4D1C), as in the stock HAL. */
typedef struct {
    uint8_t Port, Lanes;
} MTK_CAM_ROUTE;

typedef struct {
    MTK_CAM_ROUTE Route;
    uint32_t Width, Height;  /* active pixels delivered by the timing generator */
    uint32_t Stride;         /* bytes per line in memory, multiple of 16 */
    uint32_t LaneMbps;       /* per-lane data rate, decides HS trail */
    uint8_t DataType;        /* CSI-2 data type, 0x2B for RAW10 */
    uint32_t GrabX;          /* first input pixel selected at the SENINF mux */
    uint8_t TwoPixels;       /* unpack two pixels per receiver clock instead of four */
    uint8_t SkipLeader;      /* grab starts on the second line of a Height + 1 raster */
} MTK_CAM_STREAM;

/* CAMSV writes a frame header beside every image (DMAO_NORMALSV_B::_enable,
 * libimageio_plat_drv.so 0x10da90); the stock HAL gives it this many bytes
 * (capibility::GetCapibility_drv, 0x1b42b4). A frame buffer holds the image,
 * Stride * Height bytes, and the header right behind it. */
#define MTK_CAM_FRAME_HEADER_BYTES 64u

/* CAMS.CTRM supplies LK's camera termination trim, one little-endian
 * word per CSI port. Zero leaves that port's PHY defaults in place. */
#define MTK_CAM_CSI_TRIM_BYTES 12u

/* Interrupt result bits. CLAIMED: the CAMSV raised the line and the read
 * acknowledged it (or the source was masked); the ISR returns TRUE even when
 * no event bit is set. */
#define MTK_CAM_SV_IMGO_ERROR (1u << 16)
#define MTK_CAM_IRQ_SOF 0x1u
#define MTK_CAM_IRQ_DONE 0x2u
#define MTK_CAM_IRQ_ERROR 0x4u
#define MTK_CAM_IRQ_OVERRUN 0x8u
#define MTK_CAM_IRQ_CLAIMED 0x10u
#define MTK_CAM_IRQ_PROGRESS_LOST 0x20u /* interrupt state could not be acknowledged reliably */

typedef enum {
    MtkCamDmaIdle,
    MtkCamDmaProgramming,
    MtkCamDmaArmed,
    MtkCamDmaRunning,
    MtkCamDmaPoisoned
} MTK_CAM_DMA_PHASE;

/* The frame-buffer controller returns all counters in one register. RCNT
 * is the submitted buffer count, WCNT the retired count, both modulo 256.
 * The number waiting or in flight can lag an address programmed for SOF. */
typedef struct {
    uint32_t Fbc;
    uint8_t Frame;
} MTK_CAM_DMA_SAMPLE;

static inline uint8_t MtkCamFbcReadCount(uint32_t Fbc) { return (uint8_t)Fbc; }
static inline uint8_t MtkCamFbcWriteCount(uint32_t Fbc) { return (uint8_t)(Fbc >> 8); }
static inline uint32_t MtkCamFbcQueued(uint32_t Fbc) { return (Fbc >> 16) & 0x1FFu; }

enum {
    MtkCamFbcAfterReset,
    MtkCamFbcBeforeArm,
    MtkCamFbcAfterArm,
    MtkCamFbcBeforeView,
    MtkCamFbcStartSteps
};

/* State at the first IMGO error of an attempt. ReadMask says which of
 * the passive status registers were readable. InterruptStatus is taken
 * from the existing, single, read-to-acknowledge operation. */
enum {
    MtkCamDmaFaultTgSize, MtkCamDmaFaultTgState, MtkCamDmaFaultFbc,
    MtkCamDmaFaultImageAddress, MtkCamDmaFaultHeaderAddress, MtkCamDmaFaultFields
};
typedef struct {
    uint32_t InterruptStatus, ReadMask;
    uint32_t Value[MtkCamDmaFaultFields];
} MTK_CAM_DMA_FAULT;

typedef struct _MTK_CAM_SOC {
    uint32_t Signature;
    MTK_CAM_SOC_IO Io;
    int Powered;
    volatile int Streaming;  /* permits ISR register access, fenced on stop */
    volatile MTK_CAM_DMA_PHASE DmaPhase; /* partially programmed states still need Stop */
    int DmaMayWrite;         /* retirement requires disabled writers or verified domain off */
    int MclkOn[5];
    int PowerStarted;         /* CAM PWR_CON or CAM_SEL touched: PowerOff unwinds */
    uint8_t MainIsp;            /* shared parent and receiver for RAW CAM A/B */
    uint8_t MainParentReady;    /* the complete parent power-on sequence succeeded */
    uint8_t ReceiverMux;        /* CAM TG mux selected by this power session */
    struct _MTK_CAM_SOC *MainPeer; /* linked RAW CAM A/B owner, if any */
    uint32_t CsiTrim[3];      /* per port; 0: the part has no trim, the PHY keeps its default */
    MTK_CAM_STREAM Stream;
    MTK_CAM_STAGE Stage, FailedStage;
    MTK_CAM_STATUS FailedStatus;
    uint32_t FailedValue;     /* last value read in the failed step, or the
                               * offset of the register that failed */
    uint8_t ExtraInputLine;   /* the last failed capture saw exactly one extra line */
    uint32_t CamsvStatus;     /* last INT_STATUS read by the interrupt path */
    uint32_t MaskedErrors;    /* owned by the synchronized ISR during capture */
    volatile uint32_t CaptureErrors; /* raw error bits from ISR, retained until next capture */
    MTK_CAM_DMA_FAULT FirstDmaFault;  /* ISR writes; consumed only after Stop fences it */
    uint32_t StartFbc[MtkCamFbcStartSteps];
    uint8_t StartFbcValid;            /* samples reached before the viewfinder went live */
} MTK_CAM_SOC;

MTK_CAM_STATUS MtkCamSocInitialize(MTK_CAM_SOC *Soc, const MTK_CAM_SOC_IO *Io);
/* Load the three calibration words before powering the camera domain.
 * A missing or invalid payload leaves the initial PHY defaults in place. */
int MtkCamSocSetCsiTrim(MTK_CAM_SOC *Soc, const uint8_t *Data, uint32_t Bytes);
/* CAM power domain, camera clocks, SMI larb in physical bypass. On failure
 * call MtkCamSocPowerOff to unwind the partial sequence. */
MTK_CAM_STATUS MtkCamSocPowerOn(MTK_CAM_SOC *Soc);
/* Power the shared CAM and CSI path for hardware TG1 or TG2 (RAW CAM A/B).
 * The caller owns raw subdomain power and IOMMU mappings. */
MTK_CAM_STATUS MtkCamSocPowerOnMain(MTK_CAM_SOC *Soc, unsigned Tg);
/* Link two owners of the same shared CAM registers before either powers
 * the parent. Each owner can have its own callback context and IRQ fence. */
MTK_CAM_STATUS MtkCamSocLinkMain(MTK_CAM_SOC *A, MTK_CAM_SOC *B);
/* Reads the domain status first and touches the camera blocks only while the
 * domain is on. When that read fails (the lease is refused while its provider
 * sleeps) nothing is written and the state stays for a later call. */
MTK_CAM_STATUS MtkCamSocPowerOff(MTK_CAM_SOC *Soc);
/* 24 MHz sensor clock from CAMTG mux Tg (1..4). The pin function is muxed by
 * the caller (MsftFunctionConfig). */
MTK_CAM_STATUS MtkCamSocMclk(MTK_CAM_SOC *Soc, unsigned Tg, int On);
/* Validates a stream description. */
MTK_CAM_STATUS MtkCamSocValidate(const MTK_CAM_STREAM *Stream);
/* PHY, SENINF, SENINF mux and camera mux for Stream. The sensor is powered and
 * not streaming yet: the stock HAL suspends it for this step
 * (HalSensor::configure, libcam.halsensor.so 0x329d0) and resumes it last. */
MTK_CAM_STATUS MtkCamSocStartReceiver(MTK_CAM_SOC *Soc, const MTK_CAM_STREAM *Stream);
/* Program CAMSV and queue the first buffer with the viewfinder and IRQ off.
 * Publish the matching CPU-side buffer ownership before EnableCapture. */
MTK_CAM_STATUS MtkCamSocPrepareCapture(MTK_CAM_SOC *Soc, uint32_t Address, MTK_CAM_DMA_SAMPLE *Sample);
MTK_CAM_STATUS MtkCamSocEnableCapture(MTK_CAM_SOC *Soc);
/* Combined form for a caller that owns the first buffer already. */
MTK_CAM_STATUS MtkCamSocStartCapture(MTK_CAM_SOC *Soc, uint32_t Address, MTK_CAM_DMA_SAMPLE *Sample);
/* Queues the buffer at Address (below 4 GiB, 16-byte aligned, image and
 * frame header) for the next frame that starts. Sample records the hardware
 * state after the submission. Without a queued buffer CAMSV drops the frame. */
MTK_CAM_STATUS MtkCamSocArm(MTK_CAM_SOC *Soc, uint32_t Address, MTK_CAM_DMA_SAMPLE *Sample);
/* Read the controller without acknowledging CAMSV interrupt status. */
MTK_CAM_STATUS MtkCamSocQueue(MTK_CAM_SOC *Soc, MTK_CAM_DMA_SAMPLE *Sample);
/* Read current FBC/TG progress without acknowledging an interrupt.
 * Retry once if the counter advance straddles the read. */
MTK_CAM_STATUS MtkCamSocSampleProgress(MTK_CAM_SOC *Soc, MTK_CAM_DMA_SAMPLE *Sample);
/* Why the running capture delivered no frame: MtkCamNoSignal when the port
 * saw no packet, else MtkCamNoFrame. Recorded as a failure. */
MTK_CAM_STATUS MtkCamSocNoFrame(MTK_CAM_SOC *Soc);
/* Reads and decodes the CAMSV interrupt status (read clears it). Returns 0
 * only when the CAMSV is not capturing (its clocks may be off, so it is not
 * touched) or the status is empty. An error source remains gated until
 * a clean start-of-frame. A status that cannot be read masks the
 * CAMSV interrupt and returns CLAIMED | ERROR. */
uint32_t MtkCamSocInterrupt(MTK_CAM_SOC *Soc);
/* Interrupt evidence belongs to one TG epoch. A status sampled while the
 * TG advances is still acknowledged, but its DMA progress is unresolved. */
MTK_CAM_STATUS MtkCamSocSampleInterrupt(MTK_CAM_SOC *Soc, uint32_t *Flags, MTK_CAM_DMA_SAMPLE *Sample);
/* Non-acknowledging size registers from a running stream. A bit in the
 * return value marks each readable word. Caller serializes with Stop. */
unsigned MtkCamSocFrameSizes(MTK_CAM_SOC *Soc, uint32_t Sizes[2]);
/* Stops CAMSV, the muxes, CSI-2 and the PHY. Safe after a partial start.
 * Masks and acknowledges the CAMSV interrupt, then calls Io.Fence after
 * clearing Streaming, before anything that could unclock the CAMSV. */
MTK_CAM_STATUS MtkCamSocStop(MTK_CAM_SOC *Soc);

/* The registers of the capture path with their physical addresses, for the
 * record of a failed start. Call with the CAM domain on, before
 * MtkCamSocStop. A register that cannot be read has the value 0xFFFFFFFF. */
typedef struct { uint32_t Address, Value; } MTK_CAM_REGISTER;
#define MTK_CAM_SNAPSHOT_ENTRIES 63u /* 58 original pairs plus crop, mux mode, VC/DT and two TG status words */
void MtkCamSocSnapshot(MTK_CAM_SOC *Soc, MTK_CAM_REGISTER Registers[MTK_CAM_SNAPSHOT_ENTRIES]);

#endif
