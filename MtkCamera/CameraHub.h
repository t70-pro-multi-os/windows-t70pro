/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAMERA_HUB_H
#define MTK_CAMERA_HUB_H

#include <wdm.h>
#include "CameraIsp.h"

/* Kernel interface of the camera hub (MtkCameraHub.sys on CAMS) for the
 * capture driver (MtkCamera.sys). Each enumerated camera has its own
 * AVStream filter and ACPI _PLD.
 *
 * The hub is the one owner of the camera SoC block (SENINF, CAMSV, camsys
 * clocks and larb), the CAM power lease from SPM0, the sensor I2C targets,
 * the slot GPIO lines (rails shared by both slots, reset, power-down), the
 * sensor clock pins and the flash LED. It hands out raw frames; all image
 * processing (statistics, AE, AWB, conversion) belongs to the client.
 *
 * Discover the hub by GUID_DEVINTERFACE_MTK_CAMERA_HUB and query
 * GUID_MTK_CAMERA_HUB_INTERFACE_V1 on that stack (IRP_MN_QUERY_INTERFACE,
 * Size and Version as below). Header.InterfaceReference/Dereference keep
 * the hub device from being removed. Every call requires PASSIVE_LEVEL
 * except where noted.
 *
 * One slot streams at a time: the slots share supplies and the SoC block.
 * Open of a slot that is open already, or Start while the other slot
 * streams, returns STATUS_DEVICE_BUSY. */

static const GUID GUID_DEVINTERFACE_MTK_CAMERA_HUB =
    {0x6a1f4c52,0x3e0b,0x4f7d,{0x9c,0x41,0x58,0x0d,0x2b,0x7e,0x91,0x3a}};
static const GUID GUID_MTK_CAMERA_HUB_INTERFACE_V1 =
    {0x1d93b7e4,0x75c2,0x4a08,{0xb6,0x0f,0xe2,0x34,0x9a,0x51,0xc8,0x07}};
#define MTK_CAMERA_HUB_INTERFACE_VERSION 1u

#define MTK_CAMERA_SLOTS 3u
#define MTK_CAMERA_SLOT_REAR 0u   /* stock cam0 MAIN, rear, correct by 90 degrees clockwise */
#define MTK_CAMERA_SLOT_FRONT 1u  /* stock cam1 SUB, front, correct by 90 degrees counterclockwise */
#define MTK_CAMERA_SLOT_AUX_REAR 2u /* stock cam2 MAIN2, rear auxiliary */

typedef struct {
    ULONG SensorId;              /* stock SENSOR_ID constant */
    CHAR Name[16];               /* e.g. "ov13b10" */
    ULONG Width, Height;         /* raw frame after the CAMSV grab */
    ULONG Stride, Bytes;         /* DMA layout of one raw frame */
    MTK_ISP_RAW_LAYOUT Layout;   /* MtkIspRawPacked10 */
    MTK_ISP_BAYER Order;         /* of pixel (0,0) */
    USHORT BlackLevel, WhiteLevel;   /* 10-bit */
    ULONG FrameInterval100ns;    /* nominal */
    MTK_ISP_AE_LIMITS Ae;        /* exposure in lines, gain Q10 */
    ULONG InitialLines, InitialGain;
    SHORT Ccm[9];                /* Q10, stock D65 tuning */
    USHORT AwbGainR, AwbGainB;   /* Q8, stock D65 tuning */
    ULONG HasFlash;              /* the flash LED serves this slot */
    ULONG FlashMaxMs;            /* longest single flash pulse */
} MTK_CAMERA_SENSOR_INFO;

typedef struct {
    const UCHAR *Data;           /* cached, coherent kernel mapping, valid until release */
    ULONG Bytes;
    ULONG Index;                 /* pass back to ReleaseFrame */
    ULONGLONG Sequence;          /* number of the frame since Start */
    LONGLONG Qpc;                /* KeQueryPerformanceCounter at the frame-done interrupt */
    ULONG Dropped;               /* frames between the previously acquired one and this one */
    ULONG Lines, Gain;           /* exposure in effect for this frame, as far as the hub knows */
} MTK_CAMERA_FRAME;

/* Called at IRQL <= DISPATCH_LEVEL on a new frame, a pending output
 * fault or hub D0 entry. Wake the worker without calling back into the hub. */
typedef VOID MTK_CAMERA_FRAME_READY(PVOID Context);

typedef struct _MTK_CAMERA_CLIENT *PMTK_CAMERA_CLIENT;

typedef struct {
    INTERFACE Header;
    /* Identity and streaming mode of a slot as probed when the hub started;
     * STATUS_NO_SUCH_DEVICE when no supported sensor answered there. */
    NTSTATUS (NTAPI *Query)(PVOID Context, ULONG Slot, MTK_CAMERA_SENSOR_INFO *Info);
    NTSTATUS (NTAPI *Open)(PVOID Context, ULONG Slot, MTK_CAMERA_FRAME_READY *Ready, PVOID ReadyContext,
        PMTK_CAMERA_CLIENT *Client);
    /* Powers the sensor and the SoC path and starts the frame stream.
     * STATUS_DEVICE_NOT_READY until the hub is in D0; Ready then follows. */
    NTSTATUS (NTAPI *Start)(PMTK_CAMERA_CLIENT Client);
    /* Newest finished frame; older unread frames go back to the hardware.
     * STATUS_NO_MORE_ENTRIES when nothing new is ready. IRQL <= DISPATCH.
     * Recovery of a stalled output runs only on a PASSIVE_LEVEL caller. */
    NTSTATUS (NTAPI *AcquireFrame)(PMTK_CAMERA_CLIENT Client, MTK_CAMERA_FRAME *Frame);
    /* IRQL <= DISPATCH. */
    VOID (NTAPI *ReleaseFrame)(PMTK_CAMERA_CLIENT Client, ULONG Index);
    /* Lines and analog gain (Q10) for the next frames, clamped to the mode. */
    NTSTATUS (NTAPI *SetExposure)(PMTK_CAMERA_CLIENT Client, ULONG Lines, ULONG Gain);
    /* Flash LED: On with TimeoutMs 0 is torch (until turned off, Stop or
     * Close); a nonzero TimeoutMs, at most FlashMaxMs, turns it off after
     * that long. The LED has one brightness. STATUS_NOT_SUPPORTED when the
     * slot has no flash. */
    NTSTATUS (NTAPI *SetFlash)(PMTK_CAMERA_CLIENT Client, BOOLEAN On, ULONG TimeoutMs);
    /* Stops the stream, the flash and the sensor; frames still held stay
     * valid until released. */
    NTSTATUS (NTAPI *Stop)(PMTK_CAMERA_CLIENT Client);
    /* Implies Stop; every acquired frame must be released first. */
    VOID (NTAPI *Close)(PMTK_CAMERA_CLIENT Client);
} MTK_CAMERA_HUB_INTERFACE;

#endif
