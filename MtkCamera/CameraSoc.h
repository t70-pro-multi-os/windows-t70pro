/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_SOC_H
#define MTK_CAMERA_SOC_H

#include <stdint.h>

/* MT6789 (isp6s) raw capture path without the vendor HAL:
 *   sensor -> CSI D-PHY port -> SENINFn -> SENINF mux n -> camera mux -> CAMSV
 *   -> IMGO DMA into a physically contiguous buffer below 4 GiB, larb13 port in
 *   physical bypass.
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
    MtkCamCamsv = 5,      /* 0x1A092000, 12 KiB: CAMSV2..4 */
    MtkCamRegions = 6
} MTK_CAM_REGION;

static const uint64_t MtkCamRegionBase[MtkCamRegions] = {
    0x1A000000u, 0x1A001000u, 0x1A004000u, 0x1A00D000u, 0x11C80000u, 0x1A092000u
};
static const uint32_t MtkCamRegionLength[MtkCamRegions] = {
    0x1000u, 0x1000u, 0x6000u, 0x1000u, 0xC000u, 0x3000u
};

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
    MtkCamStageStop, MtkCamStagePowerOff
} MTK_CAM_STAGE;

/* CSI port: 0..2 = CSI0..CSI2. Half: 0 = both halves as one 4-lane port
 * (4D1C), 1 = A half, 2 = B half (2 lanes each). */
typedef struct {
    uint8_t Port, Half, Lanes;
    uint8_t PixelMode;  /* 0 = 1, 1 = 2, 2 = 4 pixels per clock */
} MTK_CAM_ROUTE;

typedef struct {
    MTK_CAM_ROUTE Route;
    uint32_t Width, Height;  /* active pixels of the raw stream */
    uint32_t Stride;         /* bytes per line in memory, multiple of 16 */
    uint32_t LaneMbps;       /* per-lane data rate, decides HS trail */
    uint8_t DataType;        /* CSI-2 data type, 0x2B for RAW10 */
    uint8_t CamMux;          /* camera mux feeding the CAMSV, 3..12 */
    uint8_t Camsv;           /* 0 = CAMSV2, 1 = CAMSV3, 2 = CAMSV4 */
    uint8_t ImgoLayout;      /* 0: XSIZE at 0x42C, 1: XSIZE at 0x430 */
} MTK_CAM_STREAM;

#define MTK_CAM_SENINF_HZ 208000000u
#define MTK_CAM_CAM_HZ 273000000u

/* Interrupt result bits. CLAIMED: the CAMSV raised the line and the read
 * acknowledged it (or the source was masked); the ISR returns TRUE even when
 * no event bit is set. */
#define MTK_CAM_IRQ_SOF 0x1u
#define MTK_CAM_IRQ_DONE 0x2u
#define MTK_CAM_IRQ_ERROR 0x4u
#define MTK_CAM_IRQ_OVERRUN 0x8u
#define MTK_CAM_IRQ_CLAIMED 0x10u

typedef struct {
    uint32_t Signature;
    MTK_CAM_SOC_IO Io;
    int Powered, Streaming, MclkOn[5];
    int PowerStarted;         /* CAM PWR_CON or CAM_SEL touched: PowerOff unwinds */
    MTK_CAM_STREAM Stream;
    MTK_CAM_STAGE Stage, FailedStage;
    MTK_CAM_STATUS FailedStatus;
    uint32_t FailedValue;     /* last register value read in the failed step */
    uint32_t CamsvStatus;     /* last INT_STATUS read by the interrupt path */
} MTK_CAM_SOC;

MTK_CAM_STATUS MtkCamSocInitialize(MTK_CAM_SOC *Soc, const MTK_CAM_SOC_IO *Io);
/* CAM power domain, camera clocks, SMI larb in physical bypass. On failure
 * call MtkCamSocPowerOff to unwind the partial sequence. */
MTK_CAM_STATUS MtkCamSocPowerOn(MTK_CAM_SOC *Soc);
MTK_CAM_STATUS MtkCamSocPowerOff(MTK_CAM_SOC *Soc);
/* 24 MHz sensor clock from CAMTG mux Tg (1..4). The pin function is muxed by
 * the caller (MsftFunctionConfig). */
MTK_CAM_STATUS MtkCamSocMclk(MTK_CAM_SOC *Soc, unsigned Tg, int On);
/* Validates a stream description. */
MTK_CAM_STATUS MtkCamSocValidate(const MTK_CAM_STREAM *Stream);
/* PHY, SENINF, SENINF mux and camera mux for Stream. The sensor is already
 * streaming. Waits up to SignalUs for CSI-2 packets of Stream->DataType;
 * MtkCamNoSignal leaves the receiver programmed for inspection until
 * MtkCamSocStop. */
MTK_CAM_STATUS MtkCamSocStartReceiver(MTK_CAM_SOC *Soc, const MTK_CAM_STREAM *Stream, unsigned SignalUs);
/* CAMSV TG and IMGO DMA, first buffer at Address (below 4 GiB, 16-byte aligned). */
MTK_CAM_STATUS MtkCamSocStartCapture(MTK_CAM_SOC *Soc, uint32_t Address);
/* Next buffer; double-buffered, it takes effect at the next start of frame. */
MTK_CAM_STATUS MtkCamSocArm(MTK_CAM_SOC *Soc, uint32_t Address);
/* Reads and decodes the CAMSV interrupt status (read clears it). Returns 0
 * only when the CAMSV is not capturing (its clocks may be off, so it is not
 * touched) or the status is empty. A status that cannot be read masks the
 * CAMSV interrupt and returns CLAIMED | ERROR. */
uint32_t MtkCamSocInterrupt(MTK_CAM_SOC *Soc);
/* Stops CAMSV, the muxes, CSI-2 and the PHY. Safe after a partial start.
 * Masks and acknowledges the CAMSV interrupt, then calls Io.Fence after
 * clearing Streaming, before anything that could unclock the CAMSV. */
MTK_CAM_STATUS MtkCamSocStop(MTK_CAM_SOC *Soc);

uint32_t MtkCamSocSeninf(const MTK_CAM_ROUTE *Route);

/* Diagnostic register list: Snapshot fills up to Count values in the order of
 * MtkCamSocSnapshotList and returns how many were read. */
typedef struct { uint8_t Lease, Region; uint16_t Offset; } MTK_CAM_SNAPSHOT_ENTRY;
#define MTK_CAM_SNAPSHOT_ENTRIES 40u
extern const MTK_CAM_SNAPSHOT_ENTRY MtkCamSocSnapshotList[MTK_CAM_SNAPSHOT_ENTRIES];
unsigned MtkCamSocSnapshot(MTK_CAM_SOC *Soc, uint32_t *Values, unsigned Count);

#endif
