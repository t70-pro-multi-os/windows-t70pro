/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef MTK_CAPTURE_DRIVER_H
#define MTK_CAPTURE_DRIVER_H

/* AVStream glue of the camera capture driver (MtkCamera.sys). Driver.c
 * owns the device: the hub connection, its PnP notifications, the frame
 * worker thread and the hub side of MTK_CAPTURE_OPS. Filter.c owns the KS
 * objects: descriptors built from the slot's streaming mode, format
 * intersection, the video control and extended camera control properties,
 * and the pin queues that feed the buffer side of MTK_CAPTURE_OPS.
 *
 * Locking: Lock (a KMUTEX, so the holder stays at PASSIVE_LEVEL with
 * special kernel APCs enabled, as the hub requires) serialises every call
 * into the engine and the hub. AVStream's device and control mutexes are
 * always taken before it, never after. A pin queue's spin lock is the
 * innermost lock and is the only one Process takes. */

#include <ntddk.h>
#include <windef.h>
#define NOBITMAP
#include <mmreg.h>
#undef NOBITMAP
#include <unknown.h>
#include <ks.h>
#include <ksmedia.h>
#include "CameraHub.h"
#include "CaptureCore.h"

#define CAPTURE_TAG 'pCcM'
/* Stream pointers a pin may hold for the worker. */
#define CAPTURE_QUEUE_DEPTH 8u
/* NV12 and YUY2 at every size, once with KS_VIDEOINFOHEADER and once with
 * KS_VIDEOINFOHEADER2. */
#define CAPTURE_RANGES_PER_SPECIFIER (MTK_CAPTURE_MAX_SIZES * 2u)
#define CAPTURE_RANGES (CAPTURE_RANGES_PER_SPECIFIER * 2u)
/* Frame intervals reported per range: the sensor rate, 1/2 and 1/4. */
#define CAPTURE_FRAME_RATES 3u

typedef struct {
    PKSPIN Pin;                          /* Lock */
    PIKSREFERENCECLOCK Clock;            /* Lock */
    LONG Mode;                           /* KS_VideoControlFlag_ExternalTriggerEnable */
    KSPIN_LOCK QueueLock;
    PKSSTREAM_POINTER Queue[CAPTURE_QUEUE_DEPTH];
    ULONG Head, Count;
    BOOLEAN Starved;                     /* Process stopped with buffers left */
} CAPTURE_PIN;

typedef struct {
    PKSDEVICE KsDevice;
    ULONG Slot;
    LONGLONG QpcFrequency;
    HANDLE RawLumaDiagnosticKey;         /* open only for explicit front-device opt-in */
    BOOLEAN RawLumaDiagnosticEnabled;

    KMUTEX Lock;
    MTK_CAPTURE_ENGINE *Engine;
    BOOLEAN EngineReady;                 /* initialised from the first hub query */
    MTK_CAPTURE_SENSOR Sensor;
    LONG Filters;                        /* open filter instances */
    CAPTURE_PIN Pins[MTK_CAPTURE_PINS];

    /* Hub connection, under Lock. */
    BOOLEAN HubValid;
    MTK_CAMERA_HUB_INTERFACE Hub;
    PFILE_OBJECT HubFile;
    PMTK_CAMERA_CLIENT Client;
    UNICODE_STRING HubLink;

    /* PnP notifications and the work item that acts on them. */
    PVOID InterfaceNotification;
    PVOID TargetNotification;            /* work item and teardown only */
    PIO_WORKITEM WorkItem;
    KSPIN_LOCK WorkLock;
    ULONG WorkFlags;
    BOOLEAN WorkQueued;
    BOOLEAN ShuttingDown;
    KEVENT WorkIdle;

    /* Frame worker. */
    PKTHREAD Thread;
    KEVENT FrameEvent;
    KEVENT ExitEvent;

    /* AVStream objects; the factory exists once the descriptors do. */
    PKSFILTERFACTORY Factory;
    BOOLEAN FactoryEnabled;
    ULONG RangeCount;
    KS_DATARANGE_VIDEO Ranges[CAPTURE_RANGES_PER_SPECIFIER];
    KS_DATARANGE_VIDEO2 Ranges2[CAPTURE_RANGES_PER_SPECIFIER];
    PKSDATARANGE RangeList[CAPTURE_RANGES];
    KSALLOCATOR_FRAMING_EX Framing;
    KSPIN_DESCRIPTOR_EX PinDescriptors[MTK_CAPTURE_PINS];
    KSFILTER_DESCRIPTOR FilterDescriptor;
} CAPTURE_DEVICE;

/* A connection format reduced to what the engine needs. */
typedef struct {
    MTK_ISP_PIXEL_FORMAT Format;
    ULONG Width, Height;
    ULONG StrideWidth;                   /* pixels; biWidth when rcTarget is set */
    ULONGLONG Interval;                  /* 100 ns */
    MTK_CAPTURE_LAYOUT Layout;
} CAPTURE_FORMAT;

/* Driver.c */
CAPTURE_DEVICE *CaptureDevice(PKSDEVICE Device);
void CaptureLock(CAPTURE_DEVICE *Dev);
void CaptureUnlock(CAPTURE_DEVICE *Dev);
NTSTATUS CaptureNtStatus(MTK_CAPTURE_STATUS Status);
LONGLONG CaptureNow(const CAPTURE_DEVICE *Dev);

/* Filter.c */
void CaptureBuildDescriptors(CAPTURE_DEVICE *Dev);
/* Next queued buffer of a pin, mapped; MtkCaptureEmpty when none. */
MTK_CAPTURE_STATUS CapturePinTake(CAPTURE_DEVICE *Dev, ULONG Pin, MTK_CAPTURE_BUFFER *Buffer);
void CapturePinComplete(CAPTURE_DEVICE *Dev, ULONG Pin, MTK_CAPTURE_BUFFER *Buffer,
    const MTK_CAPTURE_SAMPLE *Sample);

#endif
