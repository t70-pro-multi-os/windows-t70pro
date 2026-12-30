/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_MAIN_ISP_H
#define MTK_CAMERA_MAIN_ISP_H

#include <stddef.h>
#include <stdint.h>
#include "CameraSoc.h"

/* Registers encode offsets from the start of bank 2. The provider
 * can allocate a smaller window anywhere inside that bank. */
#define MTK_CAM_MAIN_APERTURE UINT64_C(0x200000000)
#define MTK_CAM_MAIN_REGISTER_BYTES 0x8000u
#define MTK_CAM_MAIN_CQ_ENTRIES 439u
#define MTK_CAM_MAIN_IRQ_SOF (1u << 6)

typedef enum { MtkCamMainA, MtkCamMainB } MTK_CAM_MAIN_ENGINE;

typedef struct {
    uint32_t Offset;
    uint32_t Value;
} MTK_CAM_MAIN_WRITE;

typedef struct {
    uint32_t Instruction;
    uint32_t Address;
} MTK_CAM_MAIN_CQ_ENTRY;

typedef struct {
    MTK_CAM_MAIN_CQ_ENTRY *Entries;
    size_t Capacity;
    uint32_t *Shadow;
    size_t ShadowBytes;
    uint64_t QueueDma;
    uint64_t ShadowDma;
    uint64_t Aperture;
    size_t Used;
} MTK_CAM_MAIN_CQ;

/* The owner supplies CPU and DMA views of the same buffers and has
 * configured the CAM master's address aperture. This core serializes
 * device-relative addresses within that aperture. Queue memory stays
 * owned by the engine from a trigger attempt until completion or reset. */
MTK_CAM_STATUS MtkCamMainBuildCq(MTK_CAM_MAIN_ENGINE Engine, const MTK_CAM_MAIN_WRITE *Writes,
    size_t Count, MTK_CAM_MAIN_CQ *Queue);

#define MTK_CAM_MAIN_FRAME_ALIGN 64u
#define MTK_CAM_MAIN_IMGO_LAYOUT_WRITES 8u

typedef struct {
    uint32_t Width, Height;
    uint32_t RowBytes, Pitch, FrameBytes;
} MTK_CAM_MAIN_LAYOUT;

/* IMGO uses a byte count for XSIZE and an independent memory pitch.
 * Pitch is rounded to a complete CPU cache line for frame ownership. */
MTK_CAM_STATUS MtkCamMainRaw10Layout(uint32_t Width, uint32_t Height, MTK_CAM_MAIN_LAYOUT *Layout);

/* Emit the native TG and IMGO geometry/register pair. Device addresses must
 * name pinned writable memory in bank 2, including the independent header.
 * The writer remains disabled until the caller has installed the route, CQ
 * and frame ownership. */
MTK_CAM_STATUS MtkCamMainImgoLayout(const MTK_CAM_MAIN_LAYOUT *Layout, uint64_t Aperture,
    uint64_t Image, size_t ImageBytes, uint64_t Header, size_t HeaderBytes,
    MTK_CAM_MAIN_WRITE Writes[MTK_CAM_MAIN_IMGO_LAYOUT_WRITES]);

typedef struct {
    uint32_t Signal;
    uint32_t DmaDone;
    uint32_t CqDone;
    uint32_t InputDone;
    uint32_t Drops;
    uint32_t Warnings;
} MTK_CAM_MAIN_IRQ;

typedef struct {
    MTK_CAM_MAIN_IRQ Interrupt;
    uint32_t Fbc;
} MTK_CAM_MAIN_PROGRESS;

typedef enum {
    MtkCamMainFrameIdle,
    MtkCamMainFramePending,
    MtkCamMainFrameComplete,
    MtkCamMainFrameFault
} MTK_CAM_MAIN_FRAME_STATE;

typedef struct {
    MTK_CAM_MAIN_FRAME_STATE State;
    uint8_t ReadBefore, WriteBefore, DropsBefore;
    uint8_t Submitted, Retired, Sof, Imgo, Pass1;
} MTK_CAM_MAIN_FRAME;

/* Track one FBC submission in interrupt order. Call Begin at an empty FBC
 * boundary before the address command. A fault keeps the backing owned
 * until the caller stops and resets the hardware. */
MTK_CAM_STATUS MtkCamMainBeginFrame(MTK_CAM_MAIN_FRAME *Frame, uint32_t Fbc);
MTK_CAM_MAIN_FRAME_STATE MtkCamMainAdvanceFrame(MTK_CAM_MAIN_FRAME *Frame,
    const MTK_CAM_MAIN_PROGRESS *Progress);

typedef struct {
    void *Context;
    int (*Read)(void *Context, uint32_t Offset, uint32_t *Value);
    int (*Write)(void *Context, uint32_t Offset, uint32_t Value);
    int (*SyncForDevice)(void *Context, const void *Address, size_t Bytes);
    void (*DelayUs)(void *Context, unsigned Microseconds);
    void (*ArmInterrupt)(void *Context, int On);
} MTK_CAM_MAIN_IO;

typedef enum {
    MtkCamMainNeedsReset,
    MtkCamMainIdle,
    MtkCamMainCqOwned,
    MtkCamMainConfigured,
    MtkCamMainRunning
} MTK_CAM_MAIN_STATE;

typedef struct {
    MTK_CAM_MAIN_IO Io;
    MTK_CAM_MAIN_ENGINE Engine;
    MTK_CAM_MAIN_STATE State;
    MTK_CAM_MAIN_LAYOUT Layout;
    uint8_t ImgoConfigured;
} MTK_CAM_MAIN_ISP;

/* The controller's raw domain and clocks must be on before using the
 * register operations. The caller owns the register window and fences
 * the interrupt handler while resetting or applying a stopped CQ. */
MTK_CAM_STATUS MtkCamMainInitialize(MTK_CAM_MAIN_ISP *Isp, MTK_CAM_MAIN_ENGINE Engine,
    const MTK_CAM_MAIN_IO *Io);
/* Mask the RAW interrupt sources while the register bank is powered.
 * The owner can then close the software gate and drain its ISR/DPC. */
MTK_CAM_STATUS MtkCamMainMaskInterrupts(const MTK_CAM_MAIN_ISP *Isp);
MTK_CAM_STATUS MtkCamMainReset(MTK_CAM_MAIN_ISP *Isp);
MTK_CAM_STATUS MtkCamMainApplyStoppedCq(MTK_CAM_MAIN_ISP *Isp, const MTK_CAM_MAIN_CQ *Queue);
/* Program the single-CAM, non-HDR packed Bayer10 IMGO route with the
 * sensor in standby. Queue and frame storage remain pinned in bank 2. */
MTK_CAM_STATUS MtkCamMainPrepareImgo(MTK_CAM_MAIN_ISP *Isp, const MTK_CAM_MAIN_LAYOUT *Layout,
    int TwoPixels, uint8_t Bayer, MTK_CAM_MAIN_CQ *Queue,
    uint64_t Image, size_t ImageBytes, uint64_t Header, size_t HeaderBytes);
/* Publish ownership before ringing the FBC doorbell. At runtime call
 * under the ring lock after draining all older interrupt snapshots. */
MTK_CAM_STATUS MtkCamMainQueueImgo(MTK_CAM_MAIN_ISP *Isp, MTK_CAM_MAIN_FRAME *Frame,
    uint64_t Image, size_t ImageBytes, uint64_t Header, size_t HeaderBytes);
MTK_CAM_STATUS MtkCamMainEnableImgo(MTK_CAM_MAIN_ISP *Isp, const MTK_CAM_MAIN_FRAME *Frame);
MTK_CAM_STATUS MtkCamMainReadInterrupt(const MTK_CAM_MAIN_ISP *Isp, MTK_CAM_MAIN_IRQ *Irq);
MTK_CAM_STATUS MtkCamMainReadProgress(const MTK_CAM_MAIN_ISP *Isp, MTK_CAM_MAIN_PROGRESS *Progress);

#endif
